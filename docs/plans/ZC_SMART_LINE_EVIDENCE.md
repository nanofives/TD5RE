# Round Z ZC: SMART racing line evidence (2026-12-02)

verify/zc_smart_line.py, exe at round-ZC (line defaults: minimum-curvature line, SAG 200, PAD 12, additive cap RREF 34000).
6-car all-AI field (PlayerIsAI), cops off, damage off, difficulty 1, every race waits for all cars (TD5RE_RACE_WAIT_ALL_AI, DEV).
Per config: 3 race seeds (RaceTrace default 0x1A2B3C4D, TD5RE_RACE_SEED 11, 22). Time = mean finish tick of the 6 AI slots
(estimated from pace for a car still racing at 14000 ticks). Stalls = episodes of < 24 u/t for 45 ticks before the line,
summed over the 3 seeds; spins likewise. Tracks 10-16 give identical races for every seed (the seed does not perturb them).
A = SMART before (TD5RE_AI_SMART_LINE=0, tick-identical to master), B = SMART with the line forced on.

| track | dir | tr0 A>B ticks | d% | stalls A>B | spins A>B | tr3 A>B ticks | d% | stalls A>B | spins A>B | ships |
|---|---|---|---|---|---|---|---|---|---|---|
| 0 Moscow | fwd | 7661>7643 | -0.2 | 8>8 | 15>10 | 8019>7904 | -1.4 | 10>8 | 13>5 | ON |
| 0 Moscow | rev | 10690>8789 | -17.8 | 5>6 | 2>2 | 7954>10888 | +36.9 | 17>5 | 2>11 | off |
| 1 Edinburgh | fwd | 8459>7641 | -9.7 | 7>3 | 4>0 | 8632>8069 | -6.5 | 6>7 | 5>4 | off |
| 1 Edinburgh | rev | 8141>7760 | -4.7 | 4>3 | 0>0 | 9402>9114 | -3.1 | 26>14 | 0>0 | ON |
| 2 Sydney | fwd | 6173>6026 | -2.4 | 4>2 | 7>2 | 6519>6337 | -2.8 | 0>0 | 4>4 | ON |
| 2 Sydney | rev | 5881>5832 | -0.8 | 0>0 | 0>1 | 6340>6503 | +2.6 | 0>0 | 1>1 | off |
| 3 Blue Ridge | fwd | 9099>9162 | +0.7 | 13>23 | 3>7 | 10308>10098 | -2.0 | 49>39 | 2>2 | off |
| 3 Blue Ridge | rev | 10505>12060 | +14.8 | 6>5 | 4>1 | 11420>12610 | +10.4 | 55>22 | 5>2 | off |
| 4 Jarash | fwd | 2340>2147 | -8.2 | 0>0 | 0>3 | 2322>2210 | -4.9 | 0>0 | 0>0 | ON |
| 5 Newcastle | fwd | 2288>2262 | -1.2 | 0>0 | 0>1 | 2747>2794 | +1.7 | 24>9 | 2>2 | off |
| 6 Maui | fwd | 2134>2171 | +1.7 | 1>5 | 1>1 | 2213>2246 | +1.5 | 2>4 | 0>1 | off |
| 7 Courmayeur | fwd | 2119>2065 | -2.6 | 4>0 | 1>0 | 2185>2155 | -1.4 | 4>4 | 0>2 | ON |
| 8 Honolulu | fwd | 8802>8073 | -8.3 | 3>5 | 1>2 | 9051>8345 | -7.8 | 13>2 | 6>1 | off |
| 8 Honolulu | rev | 10449>9499 | -9.1 | 10>30 | 3>4 | 11099>10446 | -5.9 | 20>30 | 0>2 | off |
| 9 Tokyo | fwd | 8903>8582 | -3.6 | 20>8 | 8>5 | 9228>9021 | -2.2 | 25>20 | 2>5 | ON |
| 9 Tokyo | rev | 9550>8857 | -7.3 | 15>17 | 1>0 | 9833>9398 | -4.4 | 15>12 | 0>1 | off |
| 10 Keswick | fwd | 8215>7650 | -6.9 | 0>9 | 3>3 | 9670>9138 | -5.5 | 3>15 | 3>3 | off |
| 10 Keswick | rev | 8168>7684 | -5.9 | 6>0 | 6>3 | 9078>9007 | -0.8 | 6>0 | 9>0 | ON |
| 11 San Francisco | fwd | 6586>5974 | -9.3 | 0>3 | 15>15 | 7094>6256 | -11.8 | 3>0 | 9>0 | off |
| 11 San Francisco | rev | 6566>5848 | -10.9 | 0>0 | 3>3 | 6807>6178 | -9.2 | 0>0 | 3>0 | ON |
| 12 Bern | fwd | 8780>8278 | -5.7 | 6>0 | 6>6 | 9931>9435 | -5.0 | 6>3 | 3>3 | ON |
| 12 Bern | rev | 9707>8237 | -15.1 | 6>3 | 6>0 | 9276>9239 | -0.4 | 0>0 | 0>0 | ON |
| 13 Kyoto | fwd | 5924>5502 | -7.1 | 0>0 | 0>0 | 6627>6552 | -1.1 | 0>3 | 0>0 | off |
| 13 Kyoto | rev | 5772>5472 | -5.2 | 0>3 | 0>6 | 6452>6170 | -4.4 | 0>0 | 0>0 | off |
| 14 Washington | fwd | 7150>6060 | -15.3 | 0>0 | 21>3 | 7345>6476 | -11.8 | 0>0 | 9>6 | ON |
| 14 Washington | rev | 7045>6085 | -13.6 | 0>0 | 3>0 | 7691>7252 | -5.7 | 0>0 | 0>0 | ON |
| 15 Munich | fwd | 6070>5630 | -7.2 | 3>0 | 0>3 | 6698>5908 | -11.8 | 0>0 | 6>0 | ON |
| 15 Munich | rev | 5744>5341 | -7.0 | 0>0 | 0>3 | 5790>5662 | -2.2 | 0>0 | 0>6 | ON |
| 16 slot 16 | fwd | 2281>2132 | -6.5 | 0>0 | 3>0 | 2278>2102 | -7.7 | 0>0 | 0>0 | ON |
| 17 slot 17 | fwd | 2194>2035 | -7.3 | 0>3 | 3>3 | 2393>2331 | -2.6 | 1>0 | 1>0 | off |
| 18 slot 18 | fwd | 2773>2902 | +4.6 | 2>14 | 5>15 | 2876>3332 | +15.8 | 3>18 | 9>19 | off |
| 26 Pelton (TD6) | fwd | 2782>2039 | -26.7 | 12>17 | 6>1 | 2777>2155 | -22.4 | 12>18 | 6>2 | off |
| 28 Lake Tahoe (TD6) | fwd | 2435>2301 | -5.5 | 23>16 | 1>1 | 2589>2516 | -2.8 | 25>23 | 0>3 | ON |
| 32 Paris (TD6) | fwd | 8364>8547 | +2.2 | 44>61 | 27>22 | 8372>8315 | -0.7 | 36>43 | 23>18 | off |
| 33 New York (TD6) | fwd | 8435>8299 | -1.6 | 33>25 | 26>23 | 8128>8513 | +4.7 | 29>35 | 12>17 | off |

Auto track (slot 60, seed 99991, 1 seed, run serially): tr0 12862>11621 ticks (-9.6%), stalls 125>102, spins 8>1;
tr3 13429>12212 (-9.1%), stalls 128>123, spins 5>5. ON. (The SMART baseline itself logs ~125 stall episodes per race there.)

Overall (70 configs x 3 seeds): B faster on 58, mean d% -4.05, stalls 625>603, spins 319>269.
Ship rule (brief): ON only where not slower on average and no added stalls, in both traffic settings -> the ON column.

RREF sweep (19 stock tracks forward, traffic 0, seed 0x1A2B3C4D), d% vs SMART before at 24000 / 34000 / 48000: no knife-edge,
per-track times move a few % at most; Newcastle +0.9 / +0.2 / -2.8 with 0 stalls at all three; Maui +13.6 at all three (aim, not cap).

Easy vs Hard (difficulty 0 vs 2, seed 0x1A2B3C4D, traffic 0), Easy slower than Hard by: base 18.6 / 14.6 / 12.9 / 29.5 / 15.9 / 22.9 %,
line 12.5 / 16.8 / 13.1 / 26.4 / 32.5 / 22.7 % (Moscow, Sydney, Newcastle, Tokyo, Kyoto, Blue Ridge).

## Re-measure on the integrated build (round Z ZI, check 3, 2026-12-02)

Same runner (verify/zc_smart_line.py), same rule (ON only if not slower on average AND no added
stall episodes, with traffic 0 and 3), same 3 seeds, on integ-roundZ (ZE's per-car order, ZA's
branch rules, ZB, ring wrap, race-to-race resets). A = TD5RE_AI_SMART_LINE=0, B = line on.

| Config | tr0 d% | tr0 stalls A>B | tr3 d% | tr3 stalls A>B | Verdict |
|---|---|---|---|---|---|
| 0 Moscow | +1.5 | 6>9 | +3.4 | 4>6 | OFF |
| 1r Edinburgh rev | -6.6 | 7>8 | +1.6 | 11>11 | OFF |
| 2 Sydney | -1.7 | 0>2 | -1.1 | 5>1 | OFF |
| 4 Jarash | +3.3 | 0>6 | -1.1 | 0>0 | OFF |
| 7 Courmayeur | -1.9 | 3>2 | -3.8 | 3>1 | ON |
| 9 Tokyo | -0.4 | 9>10 | -3.7 | 25>15 | OFF |
| 10r Keswick rev | -5.8 | 3>0 | +3.4 | 3>0 | OFF |
| 11r San Francisco rev | -10.9 | 0>0 | -11.1 | 0>0 | ON |
| 12 Bern | -15.0 | 6>0 | -11.8 | 0>6 | OFF |
| 12r Bern rev | -5.4 | 3>12 | -2.8 | 6>3 | OFF |
| 14 Washington | -14.5 | 0>0 | -8.2 | 0>0 | ON |
| 14r Washington rev | -15.1 | 0>0 | -13.1 | 0>0 | ON |
| 15 Munich | -8.6 | 3>0 | -2.9 | 0>0 | ON |
| 15r Munich rev | -4.4 | 0>0 | -7.3 | 0>0 | ON |
| 16 | -14.8 | 0>0 | -5.3 | 0>0 | ON |
| 28 Lake Tahoe | +2.3 | 9>18 | -4.1 | 13>14 | OFF |
| 60 auto track (1 seed) | -8.0 | 166>150 | -16.0 | 177>146 | ON |
| 5 Newcastle (not on the list) | -25.1 | 1>1 | -1.5 | 25>12 | stays off (no additions) |

New default list: `7,11r,14,14r,15,15r,16,60`. zc-smart-line-tokyo now forces the line on (as the
Newcastle row does), since Tokyo is off the default list.

Shipped as measured (Mariano, 2026-12-02): ON for 7 Courmayeur, 11r San Francisco reverse, 14 / 14r
Washington, 15 / 15r Munich, 16 Cheddar Cheese, 60 the auto track; off everywhere else. Extending the
list (tuning the line on the 9 that came off, measuring the TD6 slots and the reverse tracks that
were never run) is a later task.

## Known issue for the extend-the-line task

**Line forced on at Newcastle forward + the faithful per-car order (TD5RE_ACTOR_ORDER_FAITHFUL=1,
round Z ZE) = slot 5 hits the right-hand wall at span 276 at ~217 u/t** and grinds along it for about
40 ticks (ticks 810-900 of the 2-lap selftest race, 48 wall responses on slot 5, brake off, throttle
rising). It does not happen with the old order (TD5RE_ACTOR_ORDER_FAITHFUL=0) or with the line off
(the shipped config: Newcastle is not on the list). Both stall rules count it (speed rule: tick 891;
progress rule: tick 919, span 277).

Per-tick trace (TD5RE_AI_LINE_TRACE=5, every 8th tick):

| tick | span | speed (u/t) | brake | throttle |
|---|---|---|---|---|
| 808 | 274 | 195 | 0 | 191 |
| 816 | 275 | 217 | 0 | 191 |
| 824 | 275 | 130 | 0 | 192 |
| 832 | 276 | 80 | 0 | 201 |
| 848 | 276 | 19 | 0 | 202 |
| 856-880 | 276 | 10-14 | 0 | 203-204 |
| 888 | 277 | 14 | 0 | 221 |
| 904 | 277 | 57 | 0 | 221 |
| 960 | 280 | 145 | 0 | 251 |

The selftest keeps it on record: zc-smart-newcastle-shipped runs the shipped config (PASS) and its
control TD5RE_SELFTEST_ZC1_FORCE_LINE=1 forces the line on and FAILS on this wall hit.

Second spot for the same task: Washington FORWARD (config 14, on the list) spans 2349-2350 near the
end: with the line on slot 0 spins and stalls there once (selftest race, default seed), with it off
the field piles up (6 spins, 5 stalls). The shipped-line selftest row therefore uses Washington
REVERSE (config 14r), which is clean with the line on (6101 ticks, 0/0) and 20% slower without it.

## Round F FF item 3: extended line (2026-12-03)

Runner verify/zc_smart_line.py, 36 configurations x traffic 0 / 3 x seeds default / 11 / 22 (14 000-tick cap),
A = line off, B = the round Z line forced on (RREF 34000), C = the new line forced on (RREF 80000 +
PAD_SPEED 1). Verdict by verify/ff_line_shiplist.py (same rule as round Z). Whole field, A > B > C:
stalls 1095 / 1154 / 947, spins 546 / 410 / 263, mean d% B -4.32, C -2.52.

Causes found (per-tick aim trace, TD5RE_AI_LINE_TRACE=<slot>):
- RREF 34000 let the line plan ~960 u/t at R 30000; at Jarash 223-229 slot 0 ran 620-640 u/t at full
  steering lock, slid onto the rail and spun, and 3 cars piled into it (stalls at 239-242). The planned
  speed almost never capped anything. RREF 80000 (tested 34k / 80k / 140k on seed default: 140k made the
  line slower on average, +0.66%).
- Inside the 12-span pad around a road discontinuity the planned speed was forced to full speed whatever
  the radius (Newcastle 263-285, R down to 9164). PAD_SPEED 1 plans it from the radius of the path the car
  drives there (the line blended with the authored route by the weight).
- Rejected: LANES (each car keeps its own route offset around the line): stalls 357 -> 377 on seed default.
- Newcastle span 276 (forced line, per-car order): the corner is clean with the new line (row 0/0); the
  trace showed an under-steering car accelerating out of a braking event, not overspeed.

| config | B (old line) | C (new line) | ship |
|---|---|---|---|
| 0 | off: tr0  +1.5% st 15>17 sp 11>10 X | tr3  +3.4% st 12>15 sp 11>14 X | off: tr0  +0.3% st 13>13 sp 10>8 X | tr3  +3.7% st 12>10 sp 11>2 X | off |
| 0r | off: tr0  -3.1% st 22>22 sp 9>1 | tr3  -0.1% st 11>14 sp 4>1 X | off: tr0  -5.1% st 22>9 sp 9>6 | tr3  +0.9% st 11>7 sp 4>3 X | off |
| 1 | off: tr0  -6.1% st 5>5 sp 2>2 | tr3  -1.4% st 6>9 sp 4>2 X | off: tr0  -0.3% st 5>2 sp 2>0 | tr3  +2.7% st 6>13 sp 4>5 X | off |
| 1r | off: tr0  -6.6% st 9>10 sp 1>0 X | tr3  +1.6% st 16>13 sp 3>5 X | ON: tr0  -6.5% st 9>8 sp 1>1 | tr3  -2.3% st 16>12 sp 3>1 | ON |
| 2 | off: tr0  -1.7% st 2>6 sp 5>5 X | tr3  -1.1% st 7>5 sp 8>7 | off: tr0  -4.5% st 2>4 sp 5>0 X | tr3  -1.5% st 7>6 sp 8>4 | off |
| 2r | ON: tr0  -3.3% st 2>0 sp 2>1 | tr3  -2.6% st 5>1 sp 4>1 | ON: tr0  -3.6% st 2>0 sp 2>0 | tr3  -3.8% st 5>3 sp 4>3 | ON |
| 3 | off: tr0  -3.8% st 17>46 sp 7>8 X | tr3  +1.4% st 18>46 sp 6>6 X | off: tr0  -0.4% st 17>46 sp 7>0 X | tr3  -0.3% st 18>56 sp 6>5 X | off |
| 3r | ON: tr0  -4.4% st 36>10 sp 4>0 | tr3  -2.4% st 20>18 sp 4>2 | ON: tr0  -2.4% st 36>15 sp 4>1 | tr3  -3.5% st 20>8 sp 4>1 | ON |
| 4 | off: tr0  +3.3% st 0>12 sp 0>12 X | tr3  -1.1% st 0>0 sp 0>0 | ON: tr0  -6.3% st 0>0 sp 0>0 | tr3  -4.0% st 0>0 sp 0>0 | ON |
| 5 | ON: tr0 -18.5% st 3>1 sp 1>0 | tr3  -1.5% st 15>15 sp 0>6 | ON: tr0 -19.2% st 3>0 sp 1>0 | tr3  -7.5% st 15>1 sp 0>0 | ON |
| 6 | ON: tr0  -2.6% st 2>1 sp 2>0 | tr3 -10.6% st 4>4 sp 2>2 | ON: tr0  -5.7% st 2>1 sp 2>0 | tr3 -13.0% st 4>1 sp 2>0 | ON |
| 7 | off: tr0  -1.9% st 0>6 sp 0>2 X | tr3  -3.8% st 1>5 sp 0>1 X | off: tr0  -5.7% st 0>3 sp 0>0 X | tr3  +2.0% st 1>4 sp 0>0 X | off |
| 8 | off: tr0  -6.3% st 2>6 sp 0>3 X | tr3  -6.3% st 2>4 sp 1>3 X | off: tr0  -7.3% st 2>1 sp 0>0 | tr3  -4.0% st 2>4 sp 1>0 X | off |
| 8r | off: tr0  +0.7% st 14>29 sp 0>3 X | tr3  -5.4% st 7>15 sp 0>4 X | off: tr0  -2.9% st 14>19 sp 0>0 X | tr3 +10.0% st 7>22 sp 0>4 X | off |
| 9 | off: tr0  +0.4% st 17>14 sp 8>9 X | tr3  -3.7% st 29>9 sp 6>0 | off: tr0  +2.5% st 17>26 sp 8>7 X | tr3  +0.7% st 29>30 sp 6>4 X | off |
| 9r | off: tr0  +2.7% st 22>20 sp 1>0 X | tr3  -5.0% st 16>29 sp 0>2 X | off: tr0  +0.6% st 21>19 sp 1>2 X | tr3  -1.7% st 15>15 sp 0>0 | off |
| 10 | ON: tr0  -6.4% st 6>0 sp 9>0 | tr3  -1.2% st 6>0 sp 6>0 | off: tr0  -6.5% st 6>0 sp 9>3 | tr3  +0.7% st 6>6 sp 6>3 X | off |
| 10r | off: tr0  -5.8% st 6>0 sp 6>0 | tr3  +1.3% st 0>0 sp 3>3 X | ON: tr0  -5.9% st 6>0 sp 6>0 | tr3  -0.1% st 0>0 sp 3>0 | ON |
| 11 | ON: tr0  -7.7% st 9>9 sp 9>3 | tr3 -12.3% st 9>9 sp 9>18 | ON: tr0  -2.6% st 9>9 sp 9>9 | tr3  -7.8% st 9>9 sp 9>21 | ON |
| 11r | ON: tr0 -10.9% st 0>0 sp 0>0 | tr3 -11.1% st 0>0 sp 0>0 | off: tr0  -5.8% st 0>3 sp 0>3 X | tr3  -3.3% st 0>0 sp 0>0 | off |
| 12 | off: tr0  -7.2% st 6>3 sp 6>3 | tr3  -0.0% st 6>15 sp 9>12 X | off: tr0  -7.3% st 6>6 sp 6>3 | tr3  +1.6% st 6>6 sp 9>0 X | off |
| 12r | off: tr0  -5.4% st 6>15 sp 6>6 X | tr3  -4.8% st 6>6 sp 6>3 | ON: tr0  -7.4% st 6>0 sp 6>0 | tr3  -9.1% st 6>0 sp 6>0 | ON |
| 13 | ON: tr0  -4.6% st 0>0 sp 0>3 | tr3  -4.0% st 6>0 sp 3>3 | ON: tr0  -1.8% st 0>0 sp 0>0 | tr3  -3.0% st 6>0 sp 3>3 | ON |
| 13r | off: tr0  -6.2% st 0>3 sp 0>3 X | tr3  -2.5% st 0>0 sp 0>0 | off: tr0  +0.7% st 0>0 sp 0>0 X | tr3  +1.4% st 0>0 sp 0>0 X | off |
| 14 | ON: tr0 -14.5% st 9>3 sp 9>3 | tr3  -8.2% st 6>6 sp 6>3 | off: tr0 -12.5% st 9>0 sp 9>0 | tr3  -2.9% st 6>9 sp 6>12 X | off |
| 14r | ON: tr0 -15.1% st 3>0 sp 3>0 | tr3 -13.1% st 0>0 sp 0>0 | off: tr0  -9.4% st 3>0 sp 3>0 | tr3  -9.8% st 0>3 sp 0>6 X | off |
| 15 | ON: tr0  -8.6% st 3>3 sp 3>6 | tr3  -2.9% st 3>3 sp 3>3 | ON: tr0  -5.7% st 3>3 sp 3>3 | tr3  -0.6% st 3>0 sp 3>0 | ON |
| 15r | off: tr0  -4.4% st 0>3 sp 0>0 X | tr3  -7.3% st 3>0 sp 3>0 | off: tr0  -1.3% st 0>3 sp 0>3 X | tr3  -3.9% st 3>3 sp 3>3 | off |
| 16 | ON: tr0 -14.8% st 3>0 sp 3>0 | tr3  -5.3% st 0>0 sp 3>0 | ON: tr0 -15.1% st 3>0 sp 3>0 | tr3  -4.8% st 0>0 sp 3>0 | ON |
| 17 | off: tr0  -6.9% st 0>3 sp 0>3 X | tr3  -4.1% st 0>3 sp 0>0 X | off: tr0  +0.7% st 0>2 sp 0>1 X | tr3  +5.4% st 0>1 sp 0>0 X | off |
| 18 | off: tr0  +3.4% st 9>20 sp 4>25 X | tr3  +0.9% st 14>16 sp 7>17 X | off: tr0  +5.2% st 9>12 sp 4>8 X | tr3  +0.4% st 14>12 sp 7>5 X | off |
| 26 | off: tr0  +1.1% st 0>1 sp 0>1 X | tr3  +2.5% st 1>1 sp 1>2 X | off: tr0 +12.4% st 0>2 sp 0>3 X | tr3 +13.5% st 1>0 sp 1>1 X | off |
| 28 | off: tr0  +2.3% st 10>14 sp 1>5 X | tr3  -4.1% st 14>12 sp 6>2 | off: tr0  +1.3% st 10>7 sp 1>0 X | tr3  -9.4% st 13>7 sp 5>0 | off |
| 32 | ON: tr0  -1.1% st 53>44 sp 29>19 | tr3  -1.9% st 53>42 sp 31>15 | off: tr0  +4.2% st 53>21 sp 29>5 X | tr3  +5.3% st 53>36 sp 31>1 X | off |
| 33 | off: tr0  -2.9% st 43>37 sp 35>24 | tr3  +1.5% st 39>43 sp 34>29 X | off: tr0  +5.4% st 43>9 sp 35>5 X | tr3 +11.2% st 39>14 sp 34>5 X | off |
| 60 | off: tr0 -11.2% st 217>210 sp 92>45 | tr3 -19.5% st 214>223 sp 97>39 X | ON: tr0 -12.0% st 217>197 sp 92>47 | tr3 -14.8% st 214>209 sp 97>53 | ON |

New ON list (k_line_tracks_default): 1r,2r,3r,4,5,6,10r,11,12r,13,15,16,60 (13; was 8).
Off now: 7 (stalls 0>3 and 1>4, +2.0% with traffic), 14 (traffic 3: stalls 6>9), 14r (traffic 3: 0>3), 15r (0>3). The shipped-ON
selftest row moved from Washington reverse to Bern reverse (zc-smart-line-bern-rev). Newcastle is ON and
its old forced-line control passes. Line off and CLASSIC are tick-identical to the pre-change exe
(race-r1/r2, zc-smart-newcastle-shipped, zc-line-forced-tokyo, same final hashes).

## Proposal: a sturdier ship rule (not applied; the list above stays as measured)

Why the current rule is fragile, from the round F FF data:
- One stall episode flips a verdict. Of the 23 off configurations (new line, table above), 6 fail ONLY
  on an added stall count of 3 or less summed over 3 seeds while faster at both traffic settings
  (2, 8, 11r, 14, 14r, 15r), and 5 fail ONLY on a time loss under +2% with no added stalls
  (0r +0.9, 9r +0.6, 10 +0.7, 12 +1.6, 13r +0.7 / +1.4).
- On tracks 10-16 the 3 seeds give the same race (the round Z note: the seed does not perturb them;
  confirmed here: every stall / spin count there is a multiple of 3). One event is counted 3 times and
  the "3 seeds" are really 1 sample.
- Stall and spin counts on the busy configs are large and noisy (60: 214 vs 223 over 3 seeds), so
  "B <= A" is a coin flip when the true difference is near 0.

Proposed rule, in order of value:
1. Seeds that actually vary the race. Before counting a seed, check that its race differs: drop a seed
   whose final tick hash equals another seed's for the same config/variant (the runner keeps the hash
   with --keep-hash). Where the race seed does not perturb a track, vary something that does and that
   both A and B share: the grid order (TD5RE_* start-order knob, or rotate the cars across slots) or a
   per-seed start-span offset of 1-2 spans. Report the number of distinct races per config.
2. More samples: 5 distinct races per config and traffic setting (10 per config) instead of 3.
3. Stalls with a margin instead of strict "no more": ship when B's stall episodes <= A's + max(1, 10% of
   A's), counted over distinct races, AND B has no stall that A never has at the same span on 2 or more
   races (a repeatable new trouble spot is what really matters; a one-off pile-up is noise).
4. Time with a margin: mean d% <= +0.5 (not > 0), and judged per traffic setting as now.
5. Report a confidence column: per config the per-race d% spread; a config whose verdict would flip by
   removing one race is marked "marginal" and stays at its previous state (ON stays ON, off stays off)
   until more races decide it. This stops the list oscillating between rounds (round Z: 8 ON, round F:
   4 of those 8 off and 9 new ON, on the same rule).

Cost: 5 races x 2 traffic x 2 variants x 36 configs = 720 races, about 2.5 h on MARIANO-PA at 12 jobs.
