# Round F FF feature 3: extend the SMART racing line

TD5RE-only (SMART AI and the racing line are port code; no original research).

## Goal
Turn the racing line ON for as many of the 36 configurations as the evidence allows (stock 0-18,
the 12 point-to-point tracks reversed, TD6 26 / 28 / 32 / 33, the auto track 60), by fixing the
causes of the failures, not by per-track tuning tables. A configuration ships ON only when the line
is not slower on average AND adds no stall episodes, with traffic 0 and traffic 3, over 3 race seeds
(the round Z rule). CLASSIC and SMART with the line off stay tick-identical to master.

## What exists
- `td5_ai_line.c`: minimum-curvature line inside rail margins (14 %), pursuit-cut sagitta margin
  (SAG 200 %), line weight `g` ramping to 0 within `PAD` 12 spans of a road discontinuity (lane-count
  or > 30 % width jump), planned speed `1024 * sqrt(R / RREF)` with a backward braking pass; default
  ON list `7,11r,14,14r,15,15r,16,60` (round Z ZI re-measure).
- `td5_ai.c`: SMART aims at the line on span+4 (`ai_smart_line` branch of the ray brain) and uses
  the planned speed as an extra cap (`ai_line_speed_cap`).
- Evidence and known issues: `docs/plans/ZC_SMART_LINE_EVIDENCE.md`; runner `verify/zc_smart_line.py`
  (run / agg).

## Method
1. Baseline on this build (master 7d162757 + features 1-2): A = line off, B = line forced on
   (`TD5RE_AI_SMART_LINE_TRACKS=all`), 36 configurations x traffic 0 / 3 x 3 seeds (default, 11, 22),
   14 000-tick cap. Tags `f3_A_*`, `f3_B_*`.
2. For each failing configuration, find where the stalls / spins / lost time happen (span lists of
   `line_stats_stall` / `_spin`, `TD5RE_AI_LINE_TRACE=<slot>` per-tick aim trace: lateral position,
   aim, heading error, steering, planned speed and radius) and group the failures by cause.
3. Fix each cause in the line or in the aim, behind a `TD5RE_AI_SMART_LINE_*` knob whose default is
   the fix; re-run B with the fix on all 36; ship the configurations that pass the rule.
4. The ON list (`k_line_tracks_default`) is the measured passing set; everything else stays off.

## Known starting points (from the round Z evidence and this round's traces)
- Newcastle 276 (forced on, faithful per-car order): slot 5 brakes hard at span 268 behind traffic,
  then accelerates through 270-275 while its heading error grows to ~10 deg with steering at 5-22 %
  of lock, drifts from u 0.50 to 0.10 and grinds on the rail. Not overspeed (217 u/t; the line would
  allow ~750). Spans 263-285 are inside the discontinuity pad, where the planned speed is forced to
  full (no cap from the line).
- Maui +13.6 % at every RREF: the aim, not the corner speed.
- Blue Ridge reverse +14.8 %, Honolulu reverse stalls 10 -> 30, Washington forward 2349-2350 spin.

## What could break
Only races with the line on change. The rows `zc-smart-newcastle-shipped` (its forced-line control
must PASS once the corner is fixed, then the row is updated), `zc-smart-line-washington-rev` (renamed `zc-smart-line-bern-rev` when 14r left the list),
`zc-line-forced-tokyo` keep their meaning. Tick identity of CLASSIC / line-off: by hash.

## Out of scope
Per-track tuning tables, the line on custom / geo tracks, faster AI in general.
