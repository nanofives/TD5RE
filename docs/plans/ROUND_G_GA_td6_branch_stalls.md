# Round G GA item 1: AI stalls at TD6 branches (findings, brief for the next attempt)

Status 2026-12-06: causes found, no AI change shipped. Base master 2cb4d313, branch round-GA @61a9100c.

## How to measure

- Rows (named-only, run with `TD5RE_SELFTEST_ROWS`): `g1-branch-london-fwd`, `g1-branch-swiss-fwd`,
  `g1-branch-swiss-rev`, `g1-branch-cape-fwd`, `g1-branch-cape-rev`, plus the suite rows
  `za-td6-branch-london-rev`, `za-td6-branch-pelton`. Full AI field, no traffic, to the natural finish,
  branch-stall checker u_check 412 (90 ticks with no new best accumulated span).
- One run is chaotic (one contact changes the race). Judge over seeds:
  `verify/ga_ab.py --rows <the 7> --seeds 0,11,22 [--lane X] [--env K=V]`. It prints branch / main-road stalls,
  failing rows and racer stall ticks (sum of `progress_watch` END durations).
- Measure under BOTH lines: the old default and `TD5RE_AI_SMART_LINE_TRACKS=all` (what GC ships). The selftest
  now keeps a launch value of that knob (it used to clear it before every row).
- Per-car trace: `TD5RE_ZA_TRACE=slot,lo,hi` (span, sub-lane, rail distances, speed, steer, yaw, nearby cars),
  `TD5RE_AI_LANE_DIAG=slot` (SMART lane brain each tick), `target_probe` lines in race.log (aim point).
- Geometry: `re/tools/connect_branches.py characterize <strip.json>` (corridors, forks, rejoins); a span's
  cross-section is vertices `lvi .. lvi+lanes` (the near row), not `lvi` / `rvi`.

## Baseline (21 row-runs per arm: 7 rows x 3 seeds)

| Line | Branch stalls | Main-road stalls | Failing rows | Racer stall ticks |
|---|---|---|---|---|
| off (master default on these tracks) | 46 | 62 | 10 | 25,920 |
| SMART line on everywhere | 20 | 29 | 8 | 15,233 |

## The four cases

1. **Cape Hatteras reverse, corridor 602-695 (rejoins main 378).** The corridor ends in a run of right-lane
   drops: type 5 at 688, 690, 692, 7 -> 6 -> 5 -> 4 lanes (10498 -> 5991 units wide). FD's lane-drop guard
   (td5_ai.c, `drop_hi`) sees only the first drop within 6 spans, so after one drop the target is still in a
   lane that ends two spans later. Slot 1 rode u 0.84 on span 691 (its lane ends at 692) and sat on the wall
   ~250 ticks at speed 0-5 with full right lock. Still present with the line on (spans 692-694).
2. **Switzerland reverse, corridor 443-498 (rejoins main 128).** Its two right lanes are a side slope (lanes 0-2
   flat at y -9990, lane 3 falls 460 units, lane 4 another 600 to the rail). The main road's lane byte, sampled
   on the branch, is u 0.85-0.87, so cars ride the slope for the whole corridor; the slope lane ends in a wall at
   the type-5 drop on span 495. The guard pulled the target to 0.70 -> 0.50 from span ~489 but the car kept
   sliding right (0.72 -> 0.85): too late, and the target alone does not hold a car on a slope.
3. **London forward, fork 156 -> corridor 2137-2148.** London's forward "branches" are the other carriageway
   of a divided road (28 short corridors, 6-48 spans; an 8-lane span splits into two 4-lane roads). Slot 4 was
   side-swiped at the mouth by slot 5 (same sub-lane, 800 units apart, 600 vs 489 u/t; yaw swung 18 degrees with
   no steering) and slid into the corridor's outer wall at 355 u/t (raw 2138).
4. **London forward, main road at divided-road splits and rejoins.** With the line on, the same spots stall on
   every seed: main 439-441 and 457-466 (corridor 8 entry 438 / rejoin 456, corridor 9 entry 465), 666-698
   (fork 669, rejoin 688, fork 699), 1415-1421. Example: span 667, a tight bend into fork 669 (span 669 is 17210
   wide, then 4 + 4 lanes): slot 2 stops against the left rail in lane 0, slot 5 piles in behind it. London
   reverse adds a 4-car pile-up at its first corridor (2409-2411) on seed 11.

## Common factor

Every stall ends the same way: the car is **pinned on a wall at speed 0 with the wheel locked toward it, and it
never backs off.** The original's recovery script (heading misalignment > 0x320) is suppressed on branches in
the port (`!smart_on_branch`), and most of these cars are within 70 degrees of the road anyway, so it would not
fire. Racer unstick (td5_ai_traffic.c) only handles car-on-car contact, not walls.

## Candidates measured and rejected

| Candidate | Result | Why it failed |
|---|---|---|
| Keep the fork commitment on the fork span (`td5_ai_smart_branch` scans from d = 1 on shipped tracks, so the "no fork in range" tail cleared the take ON the fork span and the TD6 sight aim fell back to the main road, 10400 units sideways at London 156) | branch stalls 46 -> 83 (line off) | The lapse is real, but aiming into the corridor one span earlier sends more cars into the narrow mouth together; the mouth collisions (case 3) get worse. |
| Count every lane drop ahead (12 spans, centre of the outermost lane that survives all drops) | line off 46 -> 42; line on 20 -> 26, failing rows 8 -> 10 | Fixed Cape reverse on one seed, but with the line on the extra clamp fights the line's target near corridor ends. Not a net gain on what ships. |
| Round Z's reverse-out wedge recovery on TD6 tracks (`TD5RE_AI_WEDGE_RESET`, generated tracks only today), 360 and 150 ticks | racer stall ticks 15,233 -> 34,527 (line on), 25,920 -> 48,343 (line off); main-road stalls up to 144 | Its no-progress test reads the normalised span, which a car on a corridor or in a pile-up does not advance; reversing cars then block the cars behind. |

## What I think the real fix is

Divided-road fork handling in the SMART AI, decided per fork from the strip data:

- At a type-8 fork where the span splits into two carriageways (London forward, the lane counts of the two
  roads add up to the fork span's), treat the divider nose as a wall in the lane brain and the ray sense from
  ~10 spans before the fork: a car that stays aims inside the main carriageway's lanes, a car that takes aims
  inside the corridor's lanes, and neither may target the lanes at the split boundary.
- Space cars at the mouth: a car that takes behind a faster car in the same sub-lane yields (speed or lane)
  before the mouth instead of entering side by side. Case 3 is a mouth collision, not a steering error.
- On a TD6 branch, stop using the main road's lane byte as the lateral reference (cases 1-2): use the branch's
  own drivable band, the flat lanes that survive every drop to the corridor's end (exclude sloped edge lanes by
  vertex height and every lane that a type 5/6/7 drop removes before the type 10).
- Last, a wall unstick for racers (contact with the rail, |speed| < 24 u/t for ~45 ticks, wheel locked toward the
  wall: reverse with the opposite lock for ~1 s), keyed on wall contact and raw-span progress, not on the
  normalised span that broke the wedge recovery above.

Measure each step with `verify/ga_ab.py` under both lines; a step ships only if it lowers branch stalls AND
racer stall ticks with the SMART line on, and `za-td6-branch-*` stay green.
