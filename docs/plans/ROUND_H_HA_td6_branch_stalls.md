# Round H HA: AI stalls at TD6 branches and divided-road forks

Status 2026-12-07: two steps shipped (default on), one candidate measured and left off, the rows still fail.
Base master 6c959aac, branch round-HA. Follows docs/plans/ROUND_G_GA_td6_branch_stalls.md.

## Measurement

- Rows: `g1-branch-london-fwd`, `-swiss-fwd`, `-swiss-rev`, `-cape-fwd`, `-cape-rev` (named-only),
  `za-td6-branch-london-rev`, `za-td6-branch-pelton`. Seeds 0, 11, 22 = 21 row-runs.
- `py -3.12 -I verify/ha_ab.py --tag x [--env K=V ...]`: the three seeds in parallel lanes (about 2 min),
  same judge as `verify/ga_ab.py`. It reads the full main-road count from the selftest's verdict line
  (`ga_ab.py` reads the report CSV, which cuts a PASS row's note before that count, so it counts
  main-road stalls of failing rows only: 32 where the full count is 50).
- The default config is the judge: SMART line on, minus its exclude list (Pelton, track 26, is on it).
- Stall dossier (DEV): `--env TD5RE_HA_DOSSIER=1`, then `py -3.12 -I verify/ha_dos.py <run dir> --sum`
  prints one line per stall (airborne ticks, rail touches, cars touched, speed range, steering, throttle,
  lane target, aim angle); without `--sum` the last 128 ticks of the stalled car. One car, every tick:
  `--env TD5RE_HA_TRACE=slot,lo,hi` (adds gear, rpm, surface, wheel contact mask).
  `verify/ha_geo.py <strip.json> lo hi` prints span cross-sections.

| State | Branch stalls | Main-road stalls | Failing rows | Racer stall ticks |
|---|---|---|---|---|
| master 6c959aac | 33 | 50 | 10 of 21 | 16,700 |
| + step 1 (wall release, crawl throttle) | 18 | 52 | 10 | 11,015 |
| + step 2 (lane aim) | 12 | 32 | 8 | 8,555 |
| + round-HB merged (racing line on Pelton) = branch head | 12 | 32 | 7 | 8,069 |

Step 1 alone before the "not while touching a car" rule measured 17 / 49 / 9 / 10,665. Each arm with its
knobs off reproduces the previous state's tick hashes.

## What GA's brief got right and wrong

- Right: cars end up held on a wall and nothing backs them off; the geometry of the four cases.
- Wrong or missing, found with the dossier:
  1. "Wheel locked toward the wall" is one case of four. Many held cars have steering 0: their aim is within
     5.6 degrees of their nose, the TD6 steering law's dead band, while the wall response
     [CONFIRMED @ 0x00406B0B] takes 1.5 u/t per touching wheel per tick off them.
  2. The SMART corner cap scaled the throttle to 27..60% whatever the speed, so a stopped car before a bend
     could not pull away.
  3. Cape Hatteras reverse is a JUMP, not a lane-drop problem: at span ~675-681 the cars leave a dune at
     367 u/t, fly 28 ticks, the steering winds to 40% lock in the air (the road line swings from u 0.79 to
     0.37 under them), they land, bounce, spin 65 degrees and slide into the lane-drop wall at 690-692.
  4. London's 162 street props: an immovable one sheds 25% of a car's speed per tick of overlap, so a car
     creeps through it at ~12 u/t. Measured weight: small (prop collision off: main-road stalls 49 -> 43).
  5. The aim point is `route byte + bias` with the bias in units of the car's own span. Across a fork,
     a corridor end or a rejoin the target span is another road frame. London 465, RIGHT-table car that
     stays: bias (0.235 - 0.80) * 16013 = -9050 on main span 466 (10734 wide, byte 0.50) = an aim 3700
     units outside the left rail; it hit the inside wall at 270 u/t.
  6. The lane pull also runs at a type 11 span ahead. For a car driving forward that is a rejoin, not a
     fork: it rolls "take / stay" and is pulled to 0.18 / 0.86 of the road before a merge.

## Step 1 (shipped): racer wall release, no corner throttle cut at a crawl

`td5_ai_traffic.c` `racer_wall_release`, hooked from `td5_physics_wall_response` through
`td5_ai_note_wall_contact`. Armed by the rail touch and the car's speed (under 24 u/t with a touch in the
last 3 ticks, for 15 ticks, not while touching a car), never by span progress (that is what broke GA's
wedge candidate). PEEL: full throttle, steering holds a heading 8.4 degrees away from the touched rail's
line. REVERSE (at most 40 ticks) only when the nose is more than 34 degrees off that heading, or a peel
made no speed in 30 ticks. Two attempts, then 120 ticks off. Applies to AI racers on every track.
Knobs: `TD5RE_AI_WALL_RELEASE` (0 = off), `_ARM`, `_ANGLE`, `_CAR`; `TD5RE_AI_CORNER_CAP_MIN_V` (100 u/t,
0 = the cap always cuts the throttle). The throttle part is TD6 tracks only (`_MIN_V_TD5=1` = every track):
it also acts at every race start, and on Newcastle that turned `zc-smart-newcastle-shipped` from 0 stalls
into 7 on the default seed. The wall release runs on every track (it never engaged in that row). Log: `wall_release: slot=N ENGAGE ...` / `FREED` / `GAVE UP`.
In the 21 runs: 41 engages, 35 freed, 2 gave up, 4 handed over to another recovery.

## Step 2 (shipped): lane aim across road junctions and on corridors

`td5_track.c` lane coordinates (`td5_track_lane_to_u`, `_u_to_lane`, `_lane_walk`): a lateral position as
lane index + fraction, mapped from span to span by the walker's own rules [CONFIRMED @ 0x004440F0: type 8
sub-lane >= next lanes -> link, sub += dest lanes - cur lanes; type 10 the same; else the base nibble].
`td5_ai.c`: when a fork span, a corridor's last span or a rejoin span lies in the four spans ahead, or
the car is on a corridor, the aim is the lane brain's own target followed lane by lane down the car's
path, bias 0; the target is carried across a junction the same way. A lane that merely ends or begins
keeps the old aim: its route byte is already the next frame's (carried by lane there, the target sat
1350 units left of its line after Cape reverse 56 and the whole field hit the wall: the first cut of this
step had 5 main-road stalls per seed on that row).
Knob: `TD5RE_AI_LANE_AIM` (0 off, 1 TD6 tracks = default, 2 every shipped track).

Side effect, to decide: a car that rolled "take" but whose lane target is not in the corridor's lanes four
spans before the fork now aims down the main road and stays on it (before, its aim jumped into the
corridor). London / Switzerland / Cape entries did not move (London 96/95/90 -> 101/94/104 per seed);
Pelton's pit lane did: 4 / 4 / 2 entries -> 2 / 2 / 0, and `za-td6-branch-pelton` on seed 22 fails on "no
car entered" (it passes on the default seed the suite runs). `TD5RE_AI_LANE_AIM_KEEP_TAKE=1` keeps the old
aim for such a car: entries 4 / 5 / 2 and all six za row-runs pass, but the late swerves into corridor
mouths come back: branch stalls 12 -> 21, main-road 32 -> 34, stall ticks 8,555 -> 13,579 (worse than
step 1 alone). Default 0.

## Measured and not shipped: the fork gate (`TD5RE_AI_FORK_GATE`, default 0)

Target held to the committed side of a split fork's lane boundary instead of a pull to 0.18 / 0.86, the
commitment kept on the fork's own span, a reach test and a room-at-the-mouth rule on the fork roll, no
roll at a rejoin. With the lane aim on:

| Variant | Branch | Main | Failing | Stall ticks |
|---|---|---|---|---|
| lane aim alone (ships) | 12 | 32 | 8 | 8,555 |
| + gate, all parts | 27 | 31 | 10 | 11,845 |
| + gate, takers keep the 0.86 pull | 17 | 33 | 8 | 10,203 |
| + gate, no hold on the fork span | 30 | 37 | 8 | 15,970 |
| + gate, no reach / room rules | 24 | 37 | 7 | 11,441 |
| + gate reduced to stay-clamp + no roll at rejoins | 22 | 28 | 8 | 9,740 |

Without the lane aim the gate took London forward's main-road stalls from 40 to 12, so the idea is right
for the main road, but every variant puts more cars into corridor mouths badly (London reverse 727 ->
2409, a 2-lane corridor 2750 wide: cars cross 4800 units in 5 spans and hit its far wall) and
`za-td6-branch-london-rev` goes from 0 to 1..5 branch stalls. Left in the code behind the knob for the
next attempt; its parts have their own knobs (`_D0`, `_TAKE_ANCHOR`, `_FLIP`, `_R11`, `_SLOPE`, `_CAP`).

## What still stalls (after step 2), by cause

- London forward 485-493 (7 of the dossier's stalls): after rejoin 484 cars sit on the RIGHT wall at
  u 0.83..0.94 with the target at 0.37..0.65. Not analysed.
- London forward 808-818: a tank-slapper at 388 u/t right at rejoin 808, then the original's recovery
  script (110 ticks). The aim changes source when a junction leaves the reach; suspected, not proven.
- London forward fork 568, corridor ends 2507-2511, corridor starts 2208 / 2222 / 2322.
- Cape reverse 690-692: the jump above. Needs a speed limit over the crest at ~675 (the racing line's
  speed profile does not know about crests) more than a steering change: with the wheel held straight in
  the air the car still lands 2000 units from the left rail drifting toward it at 178 u/t.
- Swiss forward 365-375, 545: airborne 12..21 ticks before each (same family as Cape).
- The original's recovery script after a spin (script = 1 in the dossier): about one stall in eight.

## The row-runs that still fail (before the round-HB merge: 8 of 21)

After the merge 7 fail: the same list without Pelton seed 22. With HB's racing line on Pelton the pit-lane
entries are 4 / 5 / 2 per seed again, so the side effect of step 2 described above does not show on Pelton in
the merged build (it was measured with the line off there). London forward 1 / 2 / 4 branch stalls, Cape reverse seed 0
2, Switzerland forward seed 11 1, Switzerland reverse seeds 11 and 22 1 each.

| Row | Seed | Branch stalls | Corridor entries | Where, cause |
|---|---|---|---|---|
| g1-branch-london-fwd | 0 | 1 | 101 | corridor end 2507 (rejoin 1433): lands from a 23-tick jump, spins |
| g1-branch-london-fwd | 11 | 2 | 94 | corridor starts 2208, 2222: into the corridor's left wall at the mouth |
| g1-branch-london-fwd | 22 | 4 | 104 | 2322 x2 (mouth, two cars together), 2507 / 2508 (the jump above) |
| g1-branch-cape-rev | 0 | 2 | 7 | 691: the jump at ~675, lands sideways into the lane-drop wall (one car, twice) |
| g1-branch-swiss-fwd | 11 | 1 | 8 | 545: airborne 18 ticks before the corridor's sloped end |
| g1-branch-swiss-rev | 11 | 1 | 7 | 509: not analysed |
| g1-branch-swiss-rev | 22 | 1 | 6 | 516: not analysed |
| za-td6-branch-pelton | 22 | 0 | 0 | no car entered the pit lane (the side effect of step 2 above) |

## The verdict of the g1 rows (proposal, not changed)

`u_check 412` fails a row on ONE branch stall of 90 ticks. London forward has about 100 corridor entries per
race, so one stall is 1% of them, and the row has failed on every state measured. Two fairer forms:
- a RATE: branch stalls <= 3% of corridor entries (London: 3 of 100; Cape / Switzerland, 6..8 entries: 0), or
- a TICK BUDGET: racer stall ticks on branches <= 1% of the racer-ticks of the race.
With the 3% rate the branch head would pass 15 of 21 instead of 13: London seeds 0 and 11 pass (1 of 101,
2 of 94); London seed 22 (4 of 104), Cape reverse seed 0, Switzerland forward seed 11, the two Switzerland
reverse runs and Pelton seed 22 (no entry) still fail. The rows stay named-only either way until those pass.

## Blue Ridge, Newcastle, Tokyo reverse: the branch frame with the racing line (item 2)

Round Z switched the branch frame off on TD5 tracks while the racing line aims. Measured again with
`verify/zc_smart_line.py` (3 seeds x traffic 0 / 3, stalls summed over the 6 runs, against today's default):

| Track | Default | Line on + branch frame | Time, traffic 0 / 3 |
|---|---|---|---|
| Blue Ridge (3) | 19 (line off: excluded) | 10 | -10.5% / 0.0% |
| Newcastle (5) | 10 | 5 | -0.1% / -5.6% |
| Newcastle reverse (5r) | 66 | 90 | +0.1% / +11.8% |
| Tokyo reverse (9r) | 33 (line off: excluded) | 42 | +0.5% / +9.4% |

So it is a per-track list, not a switch: `TD5RE_AI_BRANCH_FRAME_LINE_TRACKS`, default "3" (Blue Ridge
forward). It takes effect when Blue Ridge leaves the racing line's exclude list (HB's list); with the list
and `TD5RE_AI_SMART_LINE_EXCLUDE=none` Blue Ridge reproduces the measured arm exactly (stalls 4 + 6).
Newcastle forward also measured better (10 -> 5) but one of its two configs went 2 -> 4, so it is not on
the list. Tokyo reverse is not fixed: the frame makes it worse, and the lane aim (`TD5RE_AI_LANE_AIM=2`)
worse again (54): `td5_track_lane_walk` does not follow a reverse native fork, whose corridor is on the low
lanes. Open.
