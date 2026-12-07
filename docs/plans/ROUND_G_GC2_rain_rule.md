# Round G GC2 item 7: the rain rule ("mild grip + AI slowed too")

Mariano 2026-12-07. One rule for strip races and the free-roam city, all defaults (each knob gives the old behaviour):

| Knob | Default | Before | What |
|---|---|---|---|
| TD5RE_RAIN_GRIP_CITY_ONLY | 0 | 1 | the wet grip applies in every race whose weather is RAIN (Moscow, Keswick, the drag strip, the city) |
| TD5RE_RAIN_GRIP | 92 | 85 | the share of grip a wet road keeps |
| TD5RE_RAIN_GRIP_LATERAL | 1 | 0 | the wet factor also scales the clamped cornering grip of every car (td5_physics.c) |
| TD5RE_RAIN_AI_CORNER | 1 | 0 | the SMART line's corner speeds x sqrt(grip) in the rain |
| TD5RE_RAIN_AI_PACE | 91 | 100 | the AI's authored coast gate (route speed byte, 0x00434AAD) x 91% in the rain |

The original game has no rain grip: g_weatherType 0x004C3DE8 is read only by 0x00440B00 (audio), 0x00446240
(particle init) and 0x00446560 (streaks); the grip table 0x004748C0 is never written [CONFIRMED]. All of this is port-only.

## How the pace factor was chosen

Goal: the gap between a careful human and the AI field in rain about what it is in the dry, no new AI stalls or spins.
Runner verify/zc_smart_line.py, analysis verify/gc_rain_pace.py. Moscow and Keswick both ways, traffic 0 and 3,
seeds default / 11 / 22 (24 races per arm). Human = slot 0 scripted (ZC_HUMAN=1: lane assist + auto throttle, human
physics); gap = slot 0's time minus the AI mean, compared with the dry race of the same configuration and seed.

Human races (rain = grip 92 + lateral + AI corner, pace varied):

| Pace | mean abs gap change (% of race) | mean gap change | finishing place change | AI stalls dry -> rain | AI spins |
|---|---|---|---|---|---|
| 100 | 3.81 | +3.74 | 0.62 | 36 -> 49 | 23 -> 22 |
| 97 | 5.51 | +5.32 | 0.58 | 36 -> 54 | 23 -> 19 |
| 94 | 1.77 | +0.84 | 0.54 | 36 -> 52 | 23 -> 29 |
| 91 | 4.52 | +2.14 | 0.54 | 36 -> 59 | 23 -> 24 |
| 88 | 3.49 | +0.81 | 0.75 | 36 -> 50 | 23 -> 26 |

The AI stall rise in these races is the sliding human in their way: in all-AI races the same rain (no human) gives
55 stalls / 27 spins against 58 / 26 dry (round G GC sweep), and lateral grip changes no AI lap (the AI never drives at
its grip limit).

All-AI races (no human), dry vs rain at each pace:

| Pace | AI time vs dry | stalls (dry 62) | spins (dry 43) |
|---|---|---|---|
| 100 | +1.3% | 70 | 41 |
| 97 | -0.6% | 77 | 44 |
| 94 | +1.2% | 64 | 60 |
| 91 | +0.9% | 59 | 32 |

91 is the only value with no new AI stalls or spins, and it narrows the human's rain gap (+2.1% vs +3.7% with no pace
cut). The measurement is noisy: the pace factor moves the AI's own time by only about 1% (the catch-up leash and the
line's caps decide most of its speed), and 3 seeds x 8 configurations is a small sample. A first version scaled the
AI's throttle instead; it added stalls (36 -> 55..74 in the human races) and was replaced.

## The city

The free-roam AI (td5_roam_ai.c) has its own driver and already scales its cornering and braking by the wet grip; the
pace factor lives in the strip AI's coast gate, which roam racers never run. f-fb-rain-race gives the same final tick
hash with and without TD5RE_RAIN_AI_PACE, so the city is not double counted. City rows at 92 + lateral pass.

## Rows

g2-rain-moscow, g2-rain-keswick (grip 92% on a strip race; control TD5RE_SELFTEST_G2_CITY_ONLY=1 fails), f-fb-rain-free,
f-fb-rain-race, f-fb-rain-off, f-fb-rain-split, police, zf1-td6-timer-budget-rome, race-r1-baseline-min,
race-r5-paint-variant, mp-race-5p: all PASS.
