# Round H HB: the SMART racing line on the seven excluded configurations

Goal (Mariano: the line on every track): take configurations off `k_line_exclude_default` (`0,3,9r,26,34,35,35r`
at master 6c959aac) once the line is at least as good there as no line.

## Measurement (fixed before any code)

`verify/hb_line.py` over `verify/zc_smart_line.py`: per configuration 3 race seeds (default, 11, 22) x traffic 0 and 3,
6-car all-AI field, line OFF (`TD5RE_AI_SMART_LINE=0`) vs ON (`TD5RE_AI_SMART_LINE_EXCLUDE=none`), both arms the same
exe. PASS = with the line on, in both traffic settings: mean time to the common timing point no more than +3%, stall
episodes and spin episodes no higher than with it off (summed over the 3 seeds). Plus the rows `police` and
`zf1-td6-timer-budget-rome` with the line on. No fix may make the configurations already on worse: a fixed sample of 6
is re-checked line-on before vs after (`verdict --apre hbS6baseB --bpre <new>`): 5 Newcastle, 8r Honolulu rev,
12 Bern, 30 Switzerland, 33 New York, 36r London rev.

Verification of the GC table: the base A/B (`hb0`) reproduces Blue Ridge and Tokyo rev exactly (8875 / stalls 14 -> 54,
17 -> 60; 8363 -> 8684, 15 -> 26). The others moved a little with the merges since (Moscow +5.2 / +3.7%, Pelton +14.8 /
+11.7%, Rome +3.7 / +7.9%, Hong Kong +8.4 / +14.0%, Hong Kong rev +15.7 / +9.4%).

## What each one is

| config | cause (measured) | owner |
|---|---|---|
| 3 Blue Ridge | fork pull at span ~299 takes cars onto the branch (raw 3111+); there they sit on the left wall (u 0.18, ~30 u/t) aiming at u 0.78. With the line on, the round Z ZA branch frame is off on TD5 tracks (`frame_line_ok`, td5_ai.c). `TD5RE_AI_BRANCH_FRAME_WITH_LINE=1` makes it PASS (-1.9% / +0.0%, stalls 14 -> 11, 17 -> 9). | HA |
| 9r Tokyo rev | its extra stalls are the same: fork at 2145-2154, branch raw 3455 entered at u 0.07, pinned at u 0 at full lock. Its other line-on stalls (1040-1050, 1190) went with the speed rule below. | HA (fork) |
| 0, 26, 34, 35, 35r | the line's corner-speed cap. Line aim only (`SPEED=2`) gives the time back and passes Moscow; line speed only (`AIM=0`) stays 5-13% slow. | HB |
| police (0) | an AI racer on Moscow's branch (line inactive there) brakes for the stopped, busted player only at the 26-tick time-to-contact (clear 3428 at 370 u/t) and scans 3-8 spans: it hits it at 59 km/h. | HB (yield) |
| zf1-rome (34) | slot 3 recovery at span 1748, out of checkpoint time. | line speed |

`police` and `zf1-td6-timer-budget-rome` PASS with the line on at master (3x each, same hash: police D8C19678AC9F6BC4,
rome D7BC4394420450AE). Both rows race in RAIN; with GC2's pre-rain values (`TD5RE_RAIN_GRIP_CITY_ONLY=1
TD5RE_RAIN_AI_CORNER=0 TD5RE_RAIN_AI_PACE=100 TD5RE_RAIN_GRIP_LATERAL=0 TD5RE_RAIN_GRIP=85`) both FAIL as GC saw
(59 km/h in the hold; 21667 ticks). GC2's rain rule (4cad6824) moved the AI and the faults stopped showing; it did not
fix them.

## Why the line was slow there

- **Radius spikes.** The planned speed comes from a 3-point circle over +-2 spans. Inside a discontinuity pad the
  blended path kinks (Pelton span 121: R 6262 between 29419 and 176149) and the backward braking pass spreads each spike
  over the approach (span 118: line 334 u/t, every line-off car ~550). SMART steers at an aim point 4 spans ahead, so a
  kink shorter than that is not a corner the car drives.
- **One corner accel for every track.** RREF 80000 = 13.1 u/t^2. The authored coast gate (route byte 2) on the authored
  line's radius gives the corner accel the track's authors used (`verify/hb_auth.py`): p50 11-20 u/t^2 on every TD6
  track (Pelton 13.9, Rome 16.4, Hong Kong 13.1 / 11.4, Paris 15.1, New York 14.8), 3-9 on every TD5 track. On TD6 the
  line planned 30-40% under the authored gate (Pelton mean 551 vs 763 u/t).

## Rules built (knobs, `td5_ai_line.c` / `td5_ai.c`)

- `TD5RE_AI_SMART_LINE_KAVG` (+-k spans) and `_KAVG_MODE` (0 mean, 1 median, 2 median inside the pads only): the speed
  from the line's curvature over the aim chord.
- `TD5RE_AI_SMART_LINE_AUTH_ACCEL` (% of the authored p50 corner accel, >= 100 corner spans) and `_AUTH_PCTL`.
  125 maps every TD6 track to RREF 41k-73k and leaves every TD5 track and the auto track at 80000.
- `TD5RE_AI_SMART_LINE_AUTH_FLOOR` (measured worse, off).
- `TD5RE_AI_YIELD_STOPPED` / `_VSTOP` / `_DECEL` / `_RACERS`: a stopped car (< 30 u/t) in my lane is braked for by
  stopping distance and scanned for that far ahead.

## What shipped (orchestrator's option C)

- **Speed S** = `KAVG` 4, median (`_KAVG_MODE` 1) + `AUTH_ACCEL` 125, applied only on the configs of
  `TD5RE_AI_SMART_LINE_SPEED_S` (default `26,34`; `all`, `none`). Every other config plans its line speed exactly as at
  master: the rows on Newcastle, Bern rev, Honolulu and forced Tokyo give master's final tick hashes.
- **Stopped-racer yield** on everywhere (`TD5RE_AI_YIELD_STOPPED` 1, `_RACERS` 1: only a stopped racer; a stopped
  traffic car is left to the avoidance, where braking for it added stalls).
- Exclude list `0,9r,35,35r` (was `0,3,9r,26,34,35,35r`). Blue Ridge (3) comes off with HA's branch-frame list
  (`TD5RE_AI_BRANCH_FRAME_LINE_TRACKS`); without HA's commit it is the base table's 14 -> 54 stalls.

## Results (final exe, both arms the same exe)

| config | tr0 off -> on | tr0 stalls | tr0 spins | tr3 off -> on | tr3 stalls | tr3 spins | verdict |
|---|---|---|---|---|---|---|---|
| 26 Pelton | 1559 -> 1595 (+2.3%) | 2 -> 2 | 2 -> 2 | 1627 -> 1612 (-0.9%) | 2 -> 1 | 4 -> 2 | PASS, off the list |
| 34 Rome | 8931 -> 8261 (-7.5%) | 101 -> 46 | 42 -> 20 | 8875 -> 8783 (-1.0%) | 64 -> 48 | 27 -> 23 | PASS, off the list |
| 0 Moscow (S) | 7507 -> 7672 (+2.2%) | 13 -> 9 | 9 -> 7 | 7812 -> 8230 (+5.4%) | 7 -> 13 | 10 -> 5 | FAIL, stays |
| 35 Hong Kong (S) | 5494 -> 5656 (+2.9%) | 30 -> 43 | 20 -> 17 | 5764 -> 5950 (+3.2%) | 28 -> 25 | 6 -> 21 | FAIL, stays |
| 35r Hong Kong rev (S) | 5420 -> 5648 (+4.2%) | 32 -> 31 | 29 -> 26 | 5993 -> 6131 (+2.3%) | 29 -> 42 | 19 -> 23 | FAIL, stays |
| 9r Tokyo rev (S) | 8907 -> 8237 (-7.5%) | 19 -> 17 | 0 -> 0 | 8709 -> 8806 (+1.1%) | 16 -> 10 | 0 -> 1 | FAIL (1 spin), stays; fork pin is HA's |

Moscow with traffic swings -1.7% .. +8.9% per seed across builds (it passed on a build where the yield also acted on
traffic: +2.8%, stalls 9 -> 9). Hong Kong rev loses at spans 1258-1290: the road halves (12k -> 5.9k), the car swings
u 0.89 -> 0.05 at full lock, then a fork and the branch at 1290.

Rows (final exe, 3x, plus once over `td5re.ini.default`, all PASS, hashes repeat): police 1CF6997178567DB9 (master
13EC7222A2FB8131, the same with `TD5RE_AI_YIELD_STOPPED=0`), zf1-td6-timer-budget-rome B2FC613CCA45240F (9182 ticks, all
six finish), zc-smart-newcastle-shipped C00DC5FBA903AFA3, zc-smart-line-bern-rev 9CB6546739A62DAD,
g5-smart-line-honolulu DA0DA6FC8C1D56E8, zc-line-forced-tokyo D303D9B53245804E (these four = master).
With the line forced on Moscow and Rome under both rain settings (3x each): police and zf1-rome PASS.

Sample of 6 already-on configs, line on, master vs final (yield only, S off there): Newcastle, Honolulu rev, Bern,
New York identical to the tick; Switzerland better (stalls 10 -> 6, 20 -> 11); London rev tr3 spins 24 -> 26 (stalls
28 -> 26, -1.2%).

## Open question for a later round

Speed S on the TD6 city sprints already on (Switzerland, New York, London rev) makes them 5-12% faster but adds spins and
stalls (`AUTH_ACCEL` alone: Switzerland spins 4 -> 13, New York 6 -> 17; the median filter alone: New York stalls
13 -> 42). [INFERRED from the per-rule runs, no frame taken] their streets are 7-9k wide with plaza gates and
discontinuity pads every few hundred spans: a faster line arrives at those width jumps with less room to correct
than Pelton's 16.8k road. A width-aware corner accel, or S outside the pads only, is the next thing to measure there.
