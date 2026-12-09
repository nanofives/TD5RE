# Round I ID: AI stalls at TD6 branches (second attempt), reverse forks, the racing line on the four excluded configs

Status 2026-12-08: items 1, 2, 3 shipped (default on, TD6 tracks) and the g1 branch rows pass on 3 seeds; item 4
shipped for the generated reverse circuits, measured and left off for the original reverse strips; item 5 measured,
no configuration leaves the exclude list; item 6 not done. Base master dd053f3e, branch round-ID. Follows
docs/plans/ROUND_H_HA_td6_branch_stalls.md and ROUND_H_HB_smart_line_excluded.md.

## Measurement

- `py -3.12 -I verify/ha_ab.py --tag x [--env K=V ...]`: 5 g1 rows + 2 za rows, race seeds 0 / 11 / 22 = 21 row-runs,
  default config. It now prints the corridor entries per row. Baseline on master reproduced exactly: 12 branch stalls,
  32 main-road, 7 failing row-runs, 8,069 racer stall ticks, 412 corridor entries.
- `verify/id_cmp.py <tagA> <tagB> [--air row:lo-hi]`: two arms side by side per row and seed (race length in ticks,
  stalls, entries) and the racers' flights that take off in a span window (`TD5RE_ID_AIR=1` logs one `id_air:` line
  per flight of 3+ ticks).
- `verify/id_crest.py <strip.json> lo hi`: the road's vertical profile offline (slope per span, slope drop, lift-off
  speed). `TD5RE_AI_CREST_DUMP=1` logs every limited crest of the race's table.
- `verify/id_forkside.py <strip.json>`: on which row vertices of a fork span each road starts.
- `verify/id_fork_ab.py`: the fork-side A/B on the 11 reverse configurations with a fork (hb_line.py's table).

| State (21 row-runs) | Branch stalls | Main-road | Failing rows | Stall ticks | Entries | Race time |
|---|---|---|---|---|---|---|
| master, old verdict (1 stall fails) | 12 | 32 | 7 | 8,069 | 412 | |
| master, new verdict (3% rate, stops at the race end) | 10 | 31 | 3 | 8,069 | 412 | 65,449 ticks |
| + fork reach alone | 6 | 28 | 2 | 5,869 | 397 | |
| + crest limit + fork reach | 1 | 12 | 0 | 2,936 | 415 | -1.8% |
| + sideways recovery guard = branch head | 1 | 4 | 0 | 790 | 405 | -2.7% |

The head state ran twice more with the same final tick hash on every row. With the four knobs at 0 the 21 hashes are
master's. Entries per row over the 3 seeds, master -> head: London forward 297 -> 293, Switzerland forward 22 -> 23,
reverse 21 -> 22, Cape Hatteras forward 22 -> 22, reverse 22 -> 23, London reverse 17 -> 18, Pelton 11 -> 11. Race time
per row: London forward -4.8%, Switzerland forward +0.5%, reverse +1.7%, Cape Hatteras forward -3.5%, reverse -2.6%.

## Item 1: crest speed limit (`TD5RE_AI_CREST`, 1 = TD6 tracks)

The racing line's speed profile knows the road's plan, not its height, and covers the ring only. `td5_ai_crest_build`
(td5_ai_line.c) makes a table over every span, ring and corridors. The strip is flat quads, so a crest is a kink
between two spans. A car leaves it along the incoming slope; where its parabola (the race's own gravity) meets the
road again is walked span by span. The allowed speed at a kink is the highest for which the flight plus 20 ticks on
the ground ends before the first hazard, every later limit can still be met braking on the ground from the landing,
and the car comes down within 25% of the road's width of the road's line. A hazard is geometry: the far end of a fork
span or of a corridor's last span, and a road that loses 20% of its width within 4 spans. A flight under 6 ticks never
limits. No per-track numbers.

| Site | Geometry | Before | After |
|---|---|---|---|
| Cape Hatteras reverse 676-678, 683-684 | slope +0.16 -> -0.20, then -0.21 again; lanes 7 -> 4 at 688-692 | over 676 at 316..424 u/t, over 683 at 264..417, the last flight lands on 687-688; 2 stalls at 691 | 336..344 and 270..293 (limits 334 / 266), lands on 684-685; 0 stalls |
| London forward corridor 2497 / 2503 | drops 0.14 / 0.17, corridor ends at 2508 | 244 airborne ticks, longest 16; stalls at 2507 / 2508 | 140, longest 12; 0 |
| Switzerland forward 365-373, 534-539 | a lane ends on the crest at 365; lanes end at 375-378 | 192 airborne ticks from 335-375; 1 branch + 4 main stalls on seed 11 | 146; 0 |

The first cut ignored only flights under 700 units and treated every lane that ends as a hazard: it limited 218 of
London's 240 crests and all 120 of Switzerland's, and Switzerland reverse lost 13.5% of its race time. That is why the
rule ignores hops and reads a narrowing road, not a lane type.

## Item 2: London mouths and rejoins

- **Fork reach** (`TD5RE_AI_FORK_REACH`, 1 = TD6 tracks; `_SLOPE` 60). Dossier, mouths 2156 / 2208 / 2222 / 2322: 4 of
  5 stalls are one car. London's corridors follow each other 5 spans apart (rejoin 563, fork 568). A car that comes
  off one is on the high lanes, sees the next fork only then, rolls "stay", cuts 3400 units left in 4 spans, is still
  right of the divider on the fork span, and the walker puts it in the corridor's left lane heading into the divider:
  250 u/t to 4. A roll that needs more than 60% sideways per unit of road left becomes the side the car is on. The
  slope is measured: the crashed cars needed 64..87%, London reverse 727 109..135%, and at London reverse 785 cars
  cross at 50..59% and get in (at 25% and 45% the rule turned those away too: za-td6-branch-london-rev entries
  17 -> 5). Round H's fork gate has the same test, measured only together with the gate's hold on the target.
- **Sideways at speed is not a spin** (`TD5RE_AI_RECOVERY_SIDEWAYS`, 1 = TD6 tracks). 21 of the 34 recovery scripts
  of the three London races start on spans 484 and 688, both rejoin spans. Span 484 is 279 units long and the road
  narrows 1107 units across it, so its heading byte (0xDB5) is 87 degrees off the road. A car off corridor 2264 at
  380 u/t reads hdelta 0xBAA..0xC3F, the script [0x00434FE0] freezes its steering for 48 ticks and it drives into the
  right wall at 494: round H's "cars on the right wall after rejoin 484". A car doing 150+ u/t nose-first while the
  table says it is 56..124 degrees off the road does not arm the script. Facing backwards arms as before. The
  808-818 tank-slapper is gone with it (no stall there in 6 runs).

## Item 3: Switzerland reverse 509 / 516 were not stalls

Slot 0 finishes (tick 1737 on seed 11, 1882 on seed 22), `ai_finish_stop` brakes every other AI car to a halt, and a
car standing on a corridor was counted as a branch stall 90 ticks later (1841, 1987). `st_za_tick` now stops at the
race-end latch. Cape Hatteras forward 674 was the same.

## The verdict (u_check 412, every row that uses it)

Branch stalls over 3% of the corridor entries fail (under 34 entries one stall fails); no car in and out of a
corridor is a FAIL; counting stops when the race is over. Red, then green: with round Z's and round H's branch rules
and this round's all off, every one of the seven rows fails on at least one seed (London forward 30 / 39 / 43 stalls
in 58 entries, Switzerland forward 3, Switzerland reverse no car entered, Cape Hatteras forward 1, reverse 1 and 2,
London reverse 1 / 1 / 3, Pelton 6 / 116 / 2); with this round's three rules off alone, Cape Hatteras reverse
(seed 0), Switzerland forward (seed 11) and London forward (seed 22: 4 in 103) fail; at the head all 21 pass. The five
g1 rows are no longer named-only.

## Item 4: which lanes of a fork lead into the corridor

The original walker has one rule and no direction test [CONFIRMED @ 0x004440F0: type 8, sub-lane < lanes of
span + 1 -> span + 1, else the forward link with sub-lane += link lanes - fork lanes]. Where each road starts on the
fork span's far row, by vertex coincidence (`verify/id_forkside.py`):

| Strip | Forks / rejoins | Corridor on |
|---|---|---|
| every forward strip, TD5 and TD6 | all | HIGH lanes |
| STRIPB.DAT the game shipped: Honolulu (level013), Sydney (014), Tokyo (015), Edinburgh (016), Blue Ridge (017), Moscow (023) | 43 / 43 | HIGH lanes |
| TD6 reverse strips (levels 007-012, 018-022) | all | HIGH lanes |
| reverse strips the port generated (gen_reverse_track.py): Courmayeur (027), Maui (028), Newcastle (029), 037, 039 | 10 / 10 | LOW lanes |

The port keyed its mirrored rule on (reverse race on a TD5 track) XOR `fork_is_left`, and `fork_is_left` is the
geometric "corridor low" itself. So the generated circuits, for which the mirror was written, ran the original rule
on low forks, and the six original strips ran the mirrored arithmetic (race.log, Moscow reverse: `jfwd_main[rev]:
span=883 sl=1 br_lanes=4 -> span=884 sl_new=-3`). `TD5RE_TRACK_FORK_SIDE_DATA` makes the side the strip's: bit 1 for
the generated strips, bit 0 for the original ones. Forward races, TD6 tracks and the auto track do not change.

A/B, 3 seeds x traffic 0 / 3 per configuration, old -> new (time to the common point, stall episodes over 3 seeds):

| Config | Side decision | Traffic 0 | Traffic 3 | Ships |
|---|---|---|---|---|
| 5r Newcastle | changes (bit 1) | -18.7%, stalls 24 -> 2 | -30.9%, 52 -> 1 | yes |
| 6r Maui | changes (bit 1) | -8.7%, 14 -> 6 | -21.9%, 28 -> 4 | yes |
| 7r Courmayeur | changes (bit 1) | -0.6%, 0 -> 0 | -2.0%, 0 -> 0 | yes |
| 18r | changes (bit 1) | -0.1%, 5 -> 5 | -0.7%, 1 -> 1 | yes |
| 17r | changes (bit 1) | +7.7%, 16 -> 47 | +4.7%, 16 -> 49 | no: on `TD5RE_TRACK_FORK_SIDE_EXCLUDE` |
| 0r Moscow | bit 0, off | +1.8%, 15 -> 20 | +1.1%, 23 -> 19 | no |
| 1r Edinburgh | bit 0, off | +0.0%, 12 -> 27 | -1.4%, 16 -> 16 | no |
| 2r Sydney | bit 0, off | +0.0%, 1 -> 1 | +0.9%, 0 -> 4 | no |
| 3r Blue Ridge | bit 0, off | +2.3%, 8 -> 7 | +3.6%, 12 -> 16 | no |
| 8r Honolulu | bit 0, off | +4.2%, 14 -> 16 | -1.7%, 15 -> 12 | no |
| 9r Tokyo | bit 0, off | -4.8%, 19 -> 22 | +0.1%, 22 -> 23 | no |

Bit 0 as measured above keeps the geometric span decision and changes the lane arithmetic and what the traffic and
lane helpers see. The original rule alone, with no geometric decision, was worse (157 -> 191 stalls over the six).
Track 17 reverse: the cars the walker now really puts on its corridor crawl there (raw 621-651, no wall contact), with
or without the branch frame under the line (32 -> 96 and 126). Default: `TD5RE_TRACK_FORK_SIDE_DATA=2`, exclude `17r`.
Every forward configuration, every TD6 one, the auto track and the six original reverse strips are unchanged (tick
hashes of the at-risk rows below).

## Item 5: the racing line on 0, 9r, 35, 35r (HB's rule: time <= +3%, stalls and spins not higher, both traffic settings)

Line off -> on, 3 seeds, this build (the TD6 rules above cut Hong Kong's line-off stalls from 30 / 28 in HB's table
to 13 / 18, so the bar is higher than in round H):

| Config | Arm | Traffic 0: time, stalls, spins | Traffic 3 | Verdict |
|---|---|---|---|---|
| 0 Moscow | line as shipped | +2.3%, 12 -> 13, 11 -> 16 | +1.8%, 10 -> 11, 15 -> 9 | FAIL (1 stall each, spins) |
| 0 Moscow | + speed S | +2.3%, 12 -> 17, 11 -> 20 | +1.2%, 10 -> 16, 15 -> 17 | FAIL |
| 0 Moscow | aim only (no line speed) | +0.2%, 12 -> 16, 11 -> 15 | +0.6%, 10 -> 24, 15 -> 21 | FAIL |
| 9r Tokyo rev | line as shipped | +9.3%, 19 -> 31, 1 -> 6 | +7.4%, 22 -> 25, 3 -> 2 | FAIL |
| 9r Tokyo rev | + fork side bit 0 (both arms) | +6.8%, 22 -> 20, 0 -> 4 | +6.4%, 23 -> 25, 2 -> 3 | FAIL |
| 35 Hong Kong | line as shipped | +16.3%, 13 -> 12, 18 -> 16 | +17.0%, 18 -> 15, 22 -> 17 | FAIL (time only) |
| 35 Hong Kong | + speed S | +7.0%, 13 -> 27, 18 -> 33 | +5.2%, 18 -> 18, 22 -> 21 | FAIL |
| 35 Hong Kong | aim only | +2.8%, 13 -> 19, 18 -> 28 | +2.7%, 18 -> 22, 22 -> 26 | FAIL |
| 35 Hong Kong | median radius only (S, AUTH_ACCEL 0) | +4.0%, 13 -> 14, 18 -> 15 | +6.4%, 18 -> 11, 22 -> 13 | FAIL |
| 35r Hong Kong rev | line as shipped | +16.0%, 26 -> 29, 34 -> 34 | +16.5%, 35 -> 26, 38 -> 30 | FAIL |
| 35r Hong Kong rev | + speed S | +3.3%, 26 -> 25, 34 -> 33 | +2.9%, 35 -> 33, 38 -> 41 | FAIL (0.3% and 3 spins) |
| 35r Hong Kong rev | aim only | +4.5%, 26 -> 41, 34 -> 51 | -0.2%, 35 -> 31, 38 -> 38 | FAIL |
| 35r Hong Kong rev | median radius only | +4.5%, 26 -> 26, 34 -> 39 | +4.1%, 35 -> 29, 38 -> 33 | FAIL |

None leaves the list: `k_line_exclude_default` stays `0,9r,35,35r`. What the arms say: on Hong Kong the line is the
safer drive (fewer stalls and spins than no line with the shipped speed rule and with the median radius) and loses on
time alone; every arm that gives the time back gives the crashes back. The closest is Hong Kong reverse with speed S.
Tokyo reverse is not the fork alone: with the walker's arithmetic corrected it is still 6-7% slower with the line.

## Open

- Item 6 (speed S on Switzerland, New York, London reverse; Washington forward 2349) was not measured.
- London forward still has 1 branch stall and 4 main-road stalls in 3 races (568, 2348, 252, 1752).
- Track 17 reverse: AI crawl on the corridor once the walker tracks it there.
- The six original reverse strips still run the mirrored lane arithmetic (bit 0): the AI's fork code downstream was
  tuned on it.
- The crest limit and the two London rules are TD6-only by default (`=2` runs them on every track; not measured).
