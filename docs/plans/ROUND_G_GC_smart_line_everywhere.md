# Round G GC item 5: SMART racing line on every track and direction

Mariano 2026-12-06: the SMART racing line (td5_ai_line.c) runs everywhere, generated tracks included.
`k_line_tracks_default` is now `"all"`; `TD5RE_AI_SMART_LINE_TRACKS=shiplist` gives the round F FF list back
(`1r,2r,3r,4,5,6,10r,11,12r,13,15,16,60`), `TD5RE_AI_SMART_LINE_EXCLUDE` still keeps listed configs off.

## Evidence

Every configuration that was NOT on the old list (35: stock forward and reverse, TD6 26-36 and the TD6 sprints
reversed), full AI field (6 cars), traffic 0 and 3, three race seeds (default, 11, 22), line off (A, the old list) vs
line on (B, all). Runner `verify/zc_smart_line.py` (210 races per arm), table `verify/gc_line_table.py`. Time = mean
of the 6 cars to a common timing point 20 spans before the line (estimated from pace when a car never got there; a
race ends at 9000 ticks). Stalls = the progress-watch rule (< 2 spans in 90 ticks), spins = 135 deg off heading at
speed. Finishers = cars that crossed the line before the 9000-tick cap, out of 36 (6 cars x 3 seeds x 2 traffic).

Verdict: OK = not slower by more than 3% and no more stall episodes, in both traffic settings.

| config | name | tr0 old -> new (d%) | tr0 stalls | tr0 spins | tr3 old -> new (d%) | tr3 stalls | tr3 spins | finishers old / new | verdict |
|---|---|---|---|---|---|---|---|---|---|
| 0 | Moscow | 7400 -> 7671 (+3.7%) | 13 -> 10 | 11 -> 6 | 7761 -> 8117 (+4.6%) | 17 -> 16 | 14 -> 2 | 36/36 / 36/36 | SLOWER |
| 0r | Moscow rev | 7076 -> 7236 (+2.3%) | 7 -> 11 | 1 -> 1 | 7894 -> 8036 (+1.8%) | 8 -> 12 | 7 -> 8 | 36/36 / 36/36 | STALLS |
| 1 | Edinburgh | 8101 -> 8024 (-0.9%) | 8 -> 5 | 2 -> 0 | 8623 -> 8362 (-3.0%) | 9 -> 4 | 2 -> 0 | 34/36 / 36/36 | OK |
| 2 | Sydney | 6080 -> 5810 (-4.4%) | 3 -> 3 | 5 -> 1 | 6408 -> 6324 (-1.3%) | 5 -> 4 | 5 -> 4 | 36/36 / 36/36 | OK |
| 3 | BlueRidge | 8875 -> 9388 (+5.8%) | 14 -> 54 | 3 -> 1 | 9581 -> 9783 (+2.1%) | 17 -> 60 | 2 -> 2 | 12/36 / 13/36 | SLOWER+STALLS |
| 7 | Courmayeur | 2033 -> 1933 (-4.9%) | 0 -> 3 | 0 -> 0 | 2069 -> 2000 (-3.3%) | 1 -> 3 | 1 -> 0 | 36/36 / 36/36 | STALLS |
| 8 | Honolulu | 8968 -> 7996 (-10.8%) | 2 -> 0 | 2 -> 1 | 8839 -> 8451 (-4.4%) | 2 -> 3 | 0 -> 3 | 29/36 / 36/36 | STALLS |
| 8r | Honolulu rev | 10108 -> 8664 (-14.3%) | 7 -> 12 | 0 -> 1 | 10478 -> 9059 (-13.5%) | 3 -> 11 | 0 -> 5 | 9/36 / 31/36 | STALLS |
| 9 | Tokyo | 8948 -> 9028 (+0.9%) | 16 -> 19 | 11 -> 5 | 9423 -> 9424 (+0.0%) | 25 -> 21 | 5 -> 6 | 22/36 / 22/36 | STALLS |
| 9r | Tokyo rev | 8363 -> 8684 (+3.8%) | 15 -> 26 | 0 -> 3 | 9630 -> 9978 (+3.6%) | 11 -> 16 | 0 -> 0 | 28/36 / 22/36 | SLOWER+STALLS |
| 10 | Keswick | 8120 -> 7590 (-6.5%) | 6 -> 0 | 9 -> 3 | 9549 -> 10300 (+7.9%) | 6 -> 3 | 6 -> 3 | 27/36 / 21/36 | SLOWER |
| 11r | SanFrancisco rev | 6497 -> 6118 (-5.8%) | 0 -> 3 | 0 -> 3 | 6646 -> 6428 (-3.3%) | 0 -> 0 | 0 -> 0 | 36/36 / 36/36 | STALLS |
| 12 | Bern | 9666 -> 8209 (-15.1%) | 6 -> 6 | 6 -> 3 | 9789 -> 9011 (-8.0%) | 3 -> 0 | 6 -> 0 | 15/36 / 18/36 | OK |
| 13r | Kyoto rev | 5782 -> 5822 (+0.7%) | 0 -> 0 | 0 -> 0 | 6438 -> 6528 (+1.4%) | 0 -> 0 | 0 -> 0 | 36/36 / 36/36 | OK |
| 14 | Washington | 7088 -> 6203 (-12.5%) | 9 -> 0 | 9 -> 0 | 7333 -> 7023 (-4.2%) | 6 -> 9 | 6 -> 12 | 36/36 / 36/36 | STALLS |
| 14r | Washington rev | 7049 -> 6386 (-9.4%) | 3 -> 0 | 3 -> 0 | 7710 -> 6954 (-9.8%) | 0 -> 3 | 0 -> 6 | 36/36 / 36/36 | STALLS |
| 15r | Munich rev | 5613 -> 5538 (-1.3%) | 0 -> 3 | 0 -> 3 | 5977 -> 5744 (-3.9%) | 3 -> 3 | 3 -> 3 | 36/36 / 36/36 | STALLS |
| 17 | Slot17 | 2100 -> 2108 (+0.4%) | 0 -> 4 | 0 -> 0 | 2220 -> 2347 (+5.7%) | 0 -> 1 | 0 -> 0 | 36/36 / 36/36 | SLOWER+STALLS |
| 18 | Slot18 | 2837 -> 2888 (+1.8%) | 12 -> 15 | 8 -> 13 | 2870 -> 2809 (-2.1%) | 13 -> 16 | 8 -> 8 | 36/36 / 36/36 | STALLS |
| 26 | Pelton | 1523 -> 1710 (+12.3%) | 1 -> 2 | 1 -> 2 | 1572 -> 1798 (+14.4%) | 2 -> 4 | 2 -> 2 | 36/36 / 36/36 | SLOWER+STALLS |
| 27 | Ireland | 1901 -> 1990 (+4.7%) | 9 -> 0 | 10 -> 0 | 1984 -> 2129 (+7.3%) | 5 -> 1 | 7 -> 1 | 36/36 / 36/36 | SLOWER |
| 28 | LakeTahoe | 2075 -> 2147 (+3.5%) | 11 -> 8 | 1 -> 0 | 2288 -> 2278 (-0.4%) | 11 -> 9 | 1 -> 0 | 36/36 / 36/36 | SLOWER |
| 29 | CapeHatteras | 2127 -> 2048 (-3.7%) | 11 -> 3 | 12 -> 2 | 2101 -> 2144 (+2.1%) | 9 -> 5 | 9 -> 3 | 36/36 / 36/36 | OK |
| 30 | Switzerland | 2353 -> 1838 (-21.9%) | 21 -> 4 | 15 -> 0 | 1899 -> 1962 (+3.3%) | 12 -> 12 | 7 -> 2 | 36/36 / 36/36 | SLOWER |
| 31 | Egypt | 2529 -> 2561 (+1.3%) | 2 -> 0 | 1 -> 0 | 2649 -> 2704 (+2.1%) | 1 -> 5 | 0 -> 0 | 36/36 / 36/36 | STALLS |
| 32 | Paris | 9008 -> 9278 (+3.0%) | 56 -> 25 | 33 -> 2 | 9328 -> 9987 (+7.1%) | 42 -> 32 | 19 -> 6 | 16/36 / 6/36 | SLOWER |
| 32r | Paris rev | 9020 -> 9377 (+4.0%) | 62 -> 29 | 44 -> 19 | 9262 -> 9881 (+6.7%) | 64 -> 19 | 30 -> 16 | 17/36 / 8/36 | SLOWER |
| 33 | NewYork | 8444 -> 9150 (+8.4%) | 35 -> 14 | 27 -> 6 | 8868 -> 9698 (+9.4%) | 46 -> 20 | 27 -> 7 | 28/36 / 9/36 | SLOWER |
| 33r | NewYork rev | 8695 -> 8928 (+2.7%) | 59 -> 17 | 56 -> 16 | 9008 -> 9528 (+5.8%) | 57 -> 27 | 50 -> 18 | 25/36 / 19/36 | SLOWER |
| 34 | Rome | 8735 -> 9164 (+4.9%) | 81 -> 42 | 51 -> 18 | 8750 -> 9437 (+7.9%) | 68 -> 43 | 39 -> 14 | 23/36 / 15/36 | SLOWER |
| 34r | Rome rev | 9091 -> 8969 (-1.3%) | 92 -> 30 | 48 -> 17 | 8957 -> 9446 (+5.5%) | 74 -> 47 | 35 -> 16 | 19/36 / 12/36 | SLOWER |
| 35 | HongKong | 5463 -> 6178 (+13.1%) | 26 -> 31 | 19 -> 17 | 5874 -> 6247 (+6.4%) | 19 -> 14 | 12 -> 4 | 36/36 / 36/36 | SLOWER+STALLS |
| 35r | HongKong rev | 5678 -> 6180 (+8.8%) | 47 -> 24 | 34 -> 21 | 5712 -> 6636 (+16.2%) | 31 -> 19 | 18 -> 18 | 36/36 / 36/36 | SLOWER |
| 36 | London | 8414 -> 8607 (+2.3%) | 82 -> 35 | 29 -> 25 | 8115 -> 8909 (+9.8%) | 60 -> 48 | 32 -> 26 | 31/36 / 20/36 | SLOWER |
| 36r | London rev | 8488 -> 8701 (+2.5%) | 68 -> 32 | 28 -> 26 | 8724 -> 8927 (+2.3%) | 72 -> 30 | 30 -> 21 | 25/36 / 26/36 | OK |

verdicts: OK 6, SLOWER 13, SLOWER+STALLS 5, STALLS 11

Whole sweep: mean time +0.76%, stall episodes 1486 -> 990, spins 862 -> 431 (A -> B).

## Reading it

- Clear wins (keep on): Honolulu both ways (-11 to -14%, finishers 9 -> 31 reversed), Bern (-15 / -8%),
  Washington both ways (-4 to -13%), Sydney, Edinburgh, Kyoto rev, Cape Hatteras, London rev. The "STALLS" verdict on
  Courmayeur, San Francisco rev, Munich rev, Washington is +2 to +6 episodes against large time gains.
- Clearly worse: Blue Ridge (stalls 14 -> 54 and 17 -> 60, +5.8%), Pelton (+12 / +14%), Hong Kong both ways
  (+6 to +16%), Tokyo rev (+3.7%, stalls 15 -> 26), Moscow forward (+3.7 / +4.6%).
- TD6 city sprints (Paris, New York, Rome, London fwd, both ways): 2-10% slower but stalls and spins roughly
  halved (Rome 81 -> 42 stalls, Paris rev 62 -> 29). Fewer of them finish inside the 9000-tick cap because they are
  slower, not because they stop.
- GA's tracks (London fwd, Switzerland, Cape Hatteras): the line REDUCES their stalls (82 -> 35, 21 -> 4, 11 -> 3
  with traffic 0); no new stall there.

## Shipped (orchestrator 2026-12-06)

"all" with a default exclude list, `k_line_exclude_default` = `0,3,9r,26,34,35,35r` in td5_ai_line.c
(`TD5RE_AI_SMART_LINE_EXCLUDE` replaces it, `none` = no exclusion): the five clearly worse configurations of the sweep,
plus Moscow forward and Rome forward, which failed a full-suite row each with the line on (below). The other TD6 city
sprints stay ON (fewer stalls and spins for a few percent of time). RREF is not tuned per family.

## The seven kept off, and what the line needs before they can come back

Where they lose, from the sweep's own logs (stall / spin episodes by track span, line on vs off, 3 seeds x traffic
0/3; "progress" = spans from the launch point). [INFERRED from these counts: no frame was taken of the spots.]

- **Blue Ridge (3)**: a pile-up at spans 310-329: 100 stall episodes with the line, none without (the rest of the
  lap is the same: 1250s 17 vs 7). The line leads the field into something there (a narrowing, a fork mouth or a
  wall the authored line avoids). Fix: look at the line's lateral u and the road width over spans 300-330 (a lane
  or width step the PAD does not cover), then re-run config 3.
- **Tokyo reverse (9r)**: stalls at spans 2150-2169 (23 vs 5); otherwise small losses. Same kind of local fix at
  that stretch.
- **Pelton (26)**: no hotspot (1-2 stalls either way); it is 12-14% slower all round the 450-span circuit. The line's
  corner speed (v from radius with TD5RE_AI_SMART_LINE_RREF 80000, one value for every track) caps this fast, wide
  circuit below what the authored speeds allow. Fix: a speed rule that lets a wide circuit run faster (per-track or
  width-aware RREF), then re-measure.
- **Hong Kong (35)**: stalls and spins at spans 830-839 (9 stalls, 7 spins with the line, none without) and time
  lost around progress 780-790 and 1730-1740: a corner whose line apex puts the car into a spin. Fix the line there.
- **Hong Kong reverse (35r)**: spins at spans 1270-1279 (4 vs 0) and time lost around progress 1410-1420 and
  1810-1820. Same.
- **Moscow forward (0)**: the full suite's `police` row failed with the line on: during the 3 s BUSTED hold an AI on
  the new line rams the stopped player car ("moved 59 km/h in the hold"). The line does not yield to a stationary
  car standing on it. Fix: the line's aim (or the SMART avoidance) must give way to a stopped car in its path; then
  re-run `police` and config 0 (the sweep had it +3.7 / +4.6% slower with half the spins).
- **Rome forward (34)**: `zf1-td6-timer-budget-rome` (tier 2, TD6 checkpoint timers) failed with the line on:
  slot 3 goes into a recovery at span 1748 (tick 5647) and finishes 275 ticks over the timer budget (the race ran
  21667 ticks against 11328 with the line off). Fix: the line around span 1748, then re-run the row and the sweep
  config (+4.9 / +7.9% slower, stalls 81 -> 42 at traffic 0).

## Proposal as sent (Mariano decides)

1. Ship "all" as decided, with a default exclude list for the clearly worse ones:
   `3,9r,26,35,35r` (Blue Ridge, Tokyo rev, Pelton, Hong Kong both ways). Knob: TD5RE_AI_SMART_LINE_EXCLUDE.
2. TD6 city sprints: keep the line on for the fewer stalls/spins, and tune its speed for that family
   (TD5RE_AI_SMART_LINE_RREF is one value for every track; the TD6 sprints want a higher one), or keep them off.
3. Moscow forward: +4% but half the spins (11 -> 6, 14 -> 2): keep on.
