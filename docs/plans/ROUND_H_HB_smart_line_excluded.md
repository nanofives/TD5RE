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

## Results

(filled in by the final measurement below)
